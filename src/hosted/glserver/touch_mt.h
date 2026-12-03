/* Hosted glserver: the touch panel's multitouch (Linux evdev protocol B) into the board's pointer ring.
   Included by glserver.c (input_thread) after ring_ptr / ring_key; tests/touch_mt_test.c includes it with stubs.
   Needs: ring_ptr(x, y, down, edge, slot, cancel), ring_key(key, down), ring_server(), PanelW/H, GuestW/H, StripOn,
   StripPressed, KmsRedraw, PanelShown (OLED idle: the strip is inert), sygl_place/axis/touch/strip_hit
   (syborg_gl_present.h), <linux/input.h>. */
#ifndef TOUCH_MT_H
#define TOUCH_MT_H
/* ---- the panel's multitouch (protocol B: slots with tracking ids), 2026-11-28. Each contact is one finger from the
   kernel's own tracking: no guessing from the single-touch emulation (BTN_TOUCH + ABS_X/Y, which follows whichever
   finger is first and jumps when it lifts). A contact that starts on the picture gets the lowest free pointer
   number (the ring's slot, the guest's TRawEvent pointer number; 0 = primary); one that starts on the key strip is
   that key; anything else is ignored until it lifts. A contact the panel marks as a palm (MT_TOOL_PALM) ends with
   a cancel. SYN_DROPPED: every slot read back from the device (EVIOCGMTSLOTS), contacts gone are released. */
#define MT_SLOTS 10
#define MT_PTRS 8
enum { MT_NONE, MT_PICTURE, MT_KEY, MT_IGNORED };
static struct {
    int id, x, y, tool;         /* the device's state of this slot (id -1: no contact) */
    int changed;                /* touched since the last report */
    int mode, ptr, key;         /* what this contact is for us */
    int cid;                    /* the tracking id the contact started with */
    int gx, gy;                 /* its last guest position */
} Mt[MT_SLOTS];
static int MtSlot, MtUsed;      /* the slot events are for; pointer numbers in use (bits) */
static struct input_absinfo MtAx, MtAy;

static void mt_reset(void)
{
    for (int s = 0; s < MT_SLOTS; s++) {
        Mt[s].id = Mt[s].cid = -1;
        Mt[s].mode = MT_NONE;
        Mt[s].changed = 0;
    }
}

static void mt_read_slots(int fd)
{
    struct { uint32_t code; int32_t v[MT_SLOTS]; } q;
    static const uint32_t codes[] = { ABS_MT_TRACKING_ID, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TOOL_TYPE };
    for (int c = 0; c < 4; c++) {
        memset(&q, 0, sizeof(q));
        q.code = codes[c];
        if (ioctl(fd, EVIOCGMTSLOTS(sizeof(q)), &q) < 0) {
            continue;
        }
        for (int s = 0; s < MT_SLOTS; s++) {
            int *f = c == 0 ? &Mt[s].id : c == 1 ? &Mt[s].x : c == 2 ? &Mt[s].y : &Mt[s].tool;
            if (*f != q.v[s]) {
                *f = q.v[s];
                Mt[s].changed = 1;
            }
        }
    }
    struct input_absinfo a;
    if (!ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &a)) {
        MtSlot = a.value;
    }
}

/* a contact ends: its pointer's release (a palm: cancelled), or its key's */
static void mt_end(int s, int cancel)
{
    if (Mt[s].mode == MT_PICTURE) {
        ring_ptr(Mt[s].gx, Mt[s].gy, 0, 1, Mt[s].ptr, cancel);
        MtUsed &= ~(1 << Mt[s].ptr);
    } else if (Mt[s].mode == MT_KEY) {
        ring_key(Mt[s].key, 0);
        StripPressed = -1;
        KmsRedraw = 1;
    }
    Mt[s].mode = MT_NONE;
    Mt[s].cid = -1;
}

/* SYN_REPORT: what changed since the last one, slot by slot */
static void mt_report(void)
{
    int pw = PanelW, ph = PanelH, sw = GuestW, sh = GuestH;
    if (!pw || !sw) {
        return;                                 /* nothing presented yet */
    }
    SyglPlace p = sygl_place(pw, ph, sw, sh, syborg_gl_kms_fit ? 2 : 1);
    for (int s = 0; s < MT_SLOTS; s++) {
        if (!Mt[s].changed) {
            continue;
        }
        Mt[s].changed = 0;
        if (Mt[s].mode != MT_NONE && (Mt[s].id < 0 || Mt[s].id != Mt[s].cid)) {
            mt_end(s, 0);                       /* lifted (or replaced by a new contact in one report) */
        }
        if (Mt[s].id < 0) {
            continue;
        }
        int px, py;
        sygl_touch_panel(TouchXf, Mt[s].x, MtAx.minimum, MtAx.maximum, Mt[s].y, MtAy.minimum, MtAy.maximum, pw, ph, &px, &py);
        int gx, gy, in = sygl_touch(p, sw, sh, px, py, &gx, &gy);
        int palm = Mt[s].tool == MT_TOOL_PALM;
        if (Mt[s].mode == MT_NONE) {            /* a new contact: where it starts decides what it is */
            Mt[s].cid = Mt[s].id;
            int hit = StripOn && PanelShown != SYGL_PANEL_IDLE ? sygl_strip_hit(pw, ph, p, px, py) : -1, n = 0;
            while (n < MT_PTRS && (MtUsed & (1 << n))) n++;
            if (palm) {
                Mt[s].mode = MT_IGNORED;
            } else if (in && n < MT_PTRS) {
                Mt[s].mode = MT_PICTURE;
                Mt[s].ptr = n;
                MtUsed |= 1 << n;
                Mt[s].gx = gx;
                Mt[s].gy = gy;
                ring_ptr(gx, gy, 1, 1, n, 0);
            } else if (!in && hit >= 0) {
                Mt[s].mode = MT_KEY;
                Mt[s].key = hit;
                ring_key(hit, 1);
                StripPressed = hit;
                KmsRedraw = 1;
                ring_server();
            } else {
                Mt[s].mode = MT_IGNORED;
            }
            continue;
        }
        if (Mt[s].mode == MT_PICTURE) {
            if (palm) {                         /* the panel decided it is a palm: no tap, no drag end */
                mt_end(s, 1);
                Mt[s].mode = MT_IGNORED;
                Mt[s].cid = Mt[s].id;
                continue;
            }
            Mt[s].gx = gx;                      /* a drag; outside the picture: along its edge */
            Mt[s].gy = gy;
            ring_ptr(gx, gy, 1, 0, Mt[s].ptr, 0);
        } else if (Mt[s].mode == MT_KEY && (StripOn && PanelShown != SYGL_PANEL_IDLE ? sygl_strip_hit(pw, ph, p, px, py) : -1) != Mt[s].key) {
            mt_end(s, 0);                       /* slid off the key: released, the rest of the contact ignored */
            Mt[s].mode = MT_IGNORED;
            Mt[s].cid = Mt[s].id;
        }
    }
}

/* one event of the multitouch panel */
static void mt_event(int fd, const struct input_event *e, int *dropped)
{
    if (e->type == EV_SYN && e->code == SYN_DROPPED) {
        *dropped = 1;                           /* the kernel's buffer overflowed: events lost */
        return;
    }
    if (*dropped) {
        if (e->type == EV_SYN && e->code == SYN_REPORT) {
            *dropped = 0;
            mt_read_slots(fd);                  /* the device's state now; contacts gone are released below */
            mt_report();
        }
        return;
    }
    if (e->type == EV_ABS) {
        if (e->code == ABS_MT_SLOT) {
            MtSlot = e->value;
            return;
        }
        if (MtSlot < 0 || MtSlot >= MT_SLOTS) {
            return;
        }
        switch (e->code) {
        case ABS_MT_TRACKING_ID: Mt[MtSlot].id = e->value; break;
        case ABS_MT_POSITION_X: Mt[MtSlot].x = e->value; break;
        case ABS_MT_POSITION_Y: Mt[MtSlot].y = e->value; break;
        case ABS_MT_TOOL_TYPE: Mt[MtSlot].tool = e->value; break;
        default: return;
        }
        Mt[MtSlot].changed = 1;
    } else if (e->type == EV_SYN && e->code == SYN_REPORT) {
        mt_report();
    }
}

#endif
