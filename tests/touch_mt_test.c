/* src/hosted/glserver/touch_mt.h (the Pixel's multitouch panel -> the board's pointer ring) on the PC: evdev
   protocol-B sequences in, ring entries out (tests/touch_mt_test.py builds and runs it). Regressions of
   2026-11-28: taps and long taps the owner never made (single-touch emulation, dropped edges). */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <linux/input.h>
#include "../src/qemu-syborg/hw/arm/syborg_gl_present.h"

static volatile int PanelW = 1080, PanelH = 2220, GuestW = 360, GuestH = 640, StripPressed = -1, KmsRedraw;
static int StripOn = 1;
static volatile int PanelShown = SYGL_PANEL_LIT;
static struct { int x, y, down, edge, slot, cancel, key; } Out[256];
static int NOut;
static void ring_ptr(int x, int y, int down, int edge, int slot, int cancel)
{
    Out[NOut++] = (typeof(Out[0])){ x, y, down, edge, slot, cancel, -1 };
}
static void ring_key(int k, int down) { Out[NOut++] = (typeof(Out[0])){ 0, 0, down, 1, -1, 0, k }; }
static void ring_server(void) {}
/* EVIOCGMTSLOTS / EVIOCGABS answered from a fake device state (resync after SYN_DROPPED) */
static int DevId[10], DevX[10], DevY[10];
int ioctl(int fd, unsigned long req, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, req);
    void *arg = __builtin_va_arg(ap, void *);
    __builtin_va_end(ap);
    if ((req & ~(0x3fffUL << 16)) == (EVIOCGMTSLOTS(0) & ~(0x3fffUL << 16))) {
        struct { uint32_t code; int32_t v[10]; } *q = arg;
        for (int s = 0; s < 10; s++)
            q->v[s] = q->code == ABS_MT_TRACKING_ID ? DevId[s] : q->code == ABS_MT_POSITION_X ? DevX[s]
                    : q->code == ABS_MT_POSITION_Y ? DevY[s] : 0;
        return 0;
    }
    return -1;
}
#include "../src/hosted/glserver/touch_mt.h"

static int Dropped;
static void ev(int type, int code, int value)
{
    struct input_event e = { .type = type, .code = code, .value = value };
    mt_event(3, &e, &Dropped);
}
#define SLOT(s) ev(EV_ABS, ABS_MT_SLOT, s)
#define ID(i) ev(EV_ABS, ABS_MT_TRACKING_ID, i)
#define XY(x, y) (ev(EV_ABS, ABS_MT_POSITION_X, x), ev(EV_ABS, ABS_MT_POSITION_Y, y))
#define TOOL(t) ev(EV_ABS, ABS_MT_TOOL_TYPE, t)
#define SYN() ev(EV_SYN, SYN_REPORT, 0)

int main(void)
{
    MtAx.minimum = 0; MtAx.maximum = 1079; MtAy.minimum = 0; MtAy.maximum = 2219;
    mt_reset();
    for (int i = 0; i < 10; i++) DevId[i] = -1;
    /* a tap: one down, one up, at the same place; nothing else */
    SLOT(0); ID(10); XY(540, 900); SYN();
    SLOT(0); ID(-1); SYN();
    assert(NOut == 2 && Out[0].down == 1 && Out[0].slot == 0 && Out[1].down == 0 && Out[1].slot == 0);
    assert(Out[1].x == Out[0].x && Out[1].y == Out[0].y && !Out[1].cancel);
    /* two fingers: the second gets pointer 1; the first lifts, the second keeps pointer 1 (no jump to pointer 0) */
    NOut = 0;
    SLOT(0); ID(11); XY(300, 600); SYN();
    SLOT(1); ID(12); XY(800, 1200); SYN();
    SLOT(1); XY(820, 1220); SYN();
    SLOT(0); ID(-1); SYN();
    SLOT(1); XY(840, 1240); SYN();
    SLOT(1); ID(-1); SYN();
    assert(NOut == 6);
    assert(Out[0].down && Out[0].slot == 0 && Out[1].down && Out[1].slot == 1 && Out[1].edge);
    assert(Out[2].down && !Out[2].edge && Out[2].slot == 1);
    assert(!Out[3].down && Out[3].slot == 0 && Out[4].slot == 1 && Out[4].down && !Out[5].down && Out[5].slot == 1);
    /* a new finger after that takes pointer 0 again (the lowest free) */
    NOut = 0;
    SLOT(3); ID(13); XY(500, 500); SYN();
    assert(NOut == 1 && Out[0].slot == 0);
    SLOT(3); ID(-1); SYN();
    /* lift and touch again inside one report (a new tracking id, no -1 seen): release, then a new press */
    NOut = 0;
    SLOT(0); ID(14); XY(100, 100); SYN();
    SLOT(0); ID(15); XY(700, 700); SYN();
    assert(NOut == 3 && Out[0].down && !Out[1].down && Out[1].x == Out[0].x && Out[2].down && Out[2].edge);
    SLOT(0); ID(-1); SYN();
    /* a palm: the panel changes the tool type of a contact: cancelled release where it was, then ignored */
    NOut = 0;
    SLOT(2); ID(16); XY(400, 800); TOOL(MT_TOOL_FINGER); SYN();
    SLOT(2); XY(420, 820); TOOL(MT_TOOL_PALM); SYN();
    SLOT(2); XY(500, 900); SYN();
    SLOT(2); ID(-1); SYN();
    assert(NOut == 2 && Out[0].down && !Out[1].down && Out[1].cancel && Out[1].x == Out[0].x);
    /* a contact that is a palm from the start: nothing at all */
    NOut = 0;
    SLOT(4); ID(17); XY(400, 800); TOOL(MT_TOOL_PALM); SYN();
    SLOT(4); ID(-1); TOOL(MT_TOOL_FINGER); SYN();
    assert(NOut == 0);
    /* the key strip under the picture: a key press and release, no pointer */
    NOut = 0;
    SLOT(0); ID(18); XY(540, 2150); SYN();
    SLOT(0); ID(-1); SYN();
    assert(NOut == 2 && Out[0].key >= 0 && Out[0].down && Out[1].key == Out[0].key && !Out[1].down);
    /* test_808_idle_button_row_inert (2026-12-01, docs/research/808-idle-screen.md): while the OLED panel shows only the
       big clock's band (idle), the black key strip sends no key and no pointer; lit again, it works */
    NOut = 0;
    PanelShown = SYGL_PANEL_IDLE;
    SLOT(0); ID(30); XY(540, 2150); SYN();
    SLOT(0); ID(-1); SYN();
    assert(NOut == 0);
    PanelShown = SYGL_PANEL_LIT;
    SLOT(0); ID(31); XY(540, 2150); SYN();
    SLOT(0); ID(-1); SYN();
    assert(NOut == 2 && Out[0].key >= 0);
    NOut = 0;
    /* events lost (SYN_DROPPED): the state is read back; a finger that lifted meanwhile is released */
    NOut = 0;
    SLOT(5); ID(19); XY(600, 600); SYN();
    ev(EV_SYN, SYN_DROPPED, 0);
    SLOT(5); XY(610, 610);                      /* ignored until the report */
    DevId[5] = -1;                              /* the device: the finger is gone */
    SYN();
    assert(NOut == 2 && Out[0].down && !Out[1].down && Out[1].slot == Out[0].slot && Dropped == 0);
    /* moves with no position change of the guest pixel still go to the ring (ring_ptr drops repeats) */
    puts("touch_mt_test: ok");
    return 0;
}
