/* The panel's page-flip queue of the hosted glserver (KMS): the buffer on the panel (cur), the one being flipped to
   (next) and the newest frame waiting for that flip (queued). Included by glserver.c, and by tests/kms_flipq_test.c
   with fake DRM/GBM calls. The includer has the DRM/GBM headers (or fakes of them) and defines kms_fb (a buffer's
   framebuffer id, 0: none), kms_count (a counter for tools) and now_ns (CLOCK_MONOTONIC), and QueueFlips.

   N9 2026-12-02 ("boot dots step back"): a flip the DSI command-mode panel took over 100 ms to finish was taken as
   done: the buffer still on the panel was released and drawn into, the next 91 flips failed EBUSY (each frame
   dropped) and the real events then completed the wrong buffers. Now a slow flip stays pending (its event comes), a
   flip refused EBUSY keeps its frame queued for the next event, only a flip without an event for a second is taken
   as done, and an event with no flip pending changes nothing. */
#ifndef KMS_FLIPQ_H
#define KMS_FLIPQ_H

static struct {
    int fd;
    uint32_t conn, crtc;
    drmModeModeInfo mode;
    struct gbm_device *gbm;
    struct gbm_surface *surf;
    struct gbm_bo *cur, *next, *queued; /* on the panel; flip pending; the newest frame waiting for that flip */
    int set;                            /* the mode is set */
    int off;                            /* the panel is switched off (GLCHAN_W_PANEL): no flips */
    uint32_t dpms_prop;                 /* the connector's DPMS property (0: none found) */
    uint64_t panel_offs, panel_drops;   /* switch-offs; frames swapped while off (released, not shown) */
    uint64_t flips, late, replaced, waits;  /* replaced: queued frames a newer one took the place of */
    uint64_t busy, stray;               /* flips refused EBUSY (kept queued); events with no flip pending (ignored) */
    int64_t next_ns;                    /* when the pending flip was asked for (CLOCK_MONOTONIC) */
    int64_t last_vblank_ns, period_ns;  /* the last flip's vblank (CLOCK_MONOTONIC), the panel's refresh period */
} K = { .fd = -1 };

static uint32_t kms_fb(struct gbm_bo *bo);
static void kms_count(int word, uint32_t v);
static int kms_flip(struct gbm_bo *bo);

static void kms_flip_done(int fd, unsigned seq, unsigned sec, unsigned usec, void *data)
{
    if (sec || usec) {
        K.last_vblank_ns = (int64_t)sec * 1000000000ll + (int64_t)usec * 1000;
    }
    if (!K.next) {                      /* no flip pending (a forced resync took it): the buffers stay as they are */
        K.stray++;
    } else {
        if (K.cur) {
            gbm_surface_release_buffer(K.surf, K.cur);
        }
        K.cur = K.next;
        K.next = NULL;
        K.flips++;
    }
    kms_count(0xC4, (uint32_t)K.flips);
    kms_count(0xC8, (uint32_t)K.late);
    if (K.queued) {                     /* the newest frame that waited for this flip goes now */
        struct gbm_bo *q = K.queued;
        K.queued = NULL;
        int r = kms_flip(q);
        if (r == 1) {
            K.queued = q;               /* still busy: it waits for the next event */
        } else if (r) {
            gbm_surface_release_buffer(K.surf, q);
        }
    }
}

/* handle a finished flip; wait: until the pending one is done (up to 100 ms per call; a flip with no event for 1 s
   is taken as done) */
static void kms_events(int wait)
{
    drmEventContext ev = { .version = 2, .page_flip_handler = kms_flip_done };
    while (K.next) {
        struct pollfd p = { K.fd, POLLIN, 0 };
        int r = poll(&p, 1, wait ? 100 : 0);
        if (r <= 0) {
            if (wait && now_ns() - K.next_ns > 1000000000ll) {   /* a lost event must not stop the phone */
                K.late++;
                fprintf(stderr, "glserver: kms: no flip event in 1 s (%lu so far)\n", (unsigned long)K.late);
                kms_flip_done(K.fd, 0, 0, 0, NULL);
            }
            return;
        }
        drmHandleEvent(K.fd, &ev);
    }
}

/* a frame swapped while the panel is on: flipped now, or queued behind the pending flip */
static void kms_queue_frame(struct gbm_bo *bo)
{
    kms_events(0);                      /* a flip already done: handle it (frees a buffer) */
    if (K.next && !QueueFlips) {
        K.waits++;
        kms_events(1);                  /* --flip-wait: the old way, this present waits for the last vblank */
    }
    if (K.next) {
        /* 2026-11-28 (design 8): a flip is pending: this frame waits as the newest (an older waiting one is
           replaced), and kms_flip_done flips it at the vblank. Before, the server's only thread waited here up to a
           refresh and every GL client with it. cur + next + queued + the buffer being drawn = GBM's 4. */
        if (K.queued) {
            gbm_surface_release_buffer(K.surf, K.queued);
            K.replaced++;
        }
        K.queued = bo;
        return;
    }
    int r = kms_flip(bo);
    if (r == 1) {
        K.queued = bo;                  /* the kernel still flips the last one: this goes at its event */
    } else if (r) {
        gbm_surface_release_buffer(K.surf, bo);
    }
}

/* a page flip of bo (its framebuffer made on first use); 0 = flipping, K.next set; 1 = busy (a flip the kernel
   still has pending: try again at its event); -1 = failed */
static int kms_flip(struct gbm_bo *bo)
{
    uint32_t fb = kms_fb(bo);
    if (!fb) {
        return -1;
    }
    if (drmModePageFlip(K.fd, K.crtc, fb, DRM_MODE_PAGE_FLIP_EVENT, NULL)) {
        if (errno == EBUSY) {
            K.busy++;
            return 1;
        }
        perror("glserver: kms: drmModePageFlip");
        return -1;
    }
    K.next = bo;
    K.next_ns = now_ns();
    return 0;
}

#endif
