/*
 * web-ui.c: the browser's screen and keys for the WebAssembly build of the EKA1 / Communicator boards
 * (docs/web.md). Built only by scripts/build-qemu-wasm.sh (into ui/ of build/qemu-wasm's tree), never native.
 *
 * QEMU runs in a worker (-sPROXY_TO_PTHREAD); the page owns the canvas. Both share the wasm memory:
 *  - screen: a QEMU_CLOCK_REALTIME timer in the main loop refreshes every graphic console (qemu_console_hw_update)
 *    and hands the surface to the page (Module.qembianFrame(index, rgba, w, h)), at most WEB_FPS a second;
 *  - keys: the page calls web_key(linux_code, down) on its own thread; the codes go through a lock-free
 *    ring and the timer sends them to the board as Linux key codes (qemu_input_event_send_key_linux), the way
 *    the boards take keys from QMP. Any board with a graphic console and a QEMU input handler works unchanged;
 *  - pen / mouse: web_pointer(x, y, down), x and y 0..32767 across screen 0, through the same ring as an absolute
 *    pointer and the left button (the boards with a touch screen take INPUT_EVENT_KIND_ABS + BTN: r380_input.c).
 * Surfaces are 32-bit xRGB (as every board of ours makes them); the page swaps them to RGBA.
 */
#include "qemu/osdep.h"
#include "qemu/timer.h"
#include "qemu/notify.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "ui/input.h"
#include "system/system.h"
#include <emscripten.h>
#include <emscripten/threading.h>

#define WEB_FPS     30
#define WEB_RING    1024                /* input events queued between two ticks */
#define WEB_PEN     (1ull << 62)        /* ring entry: a pointer event (else a key) */
#define WEB_SCREENS 4                   /* graphic consoles shown (the 9500 has two screens) */

static QEMUTimer *web_tick;
static uint64_t web_ring[WEB_RING];
static unsigned web_head, web_tail;    /* written by the page (head; its one thread) and the main loop (tail) */
static bool web_pen_down;
static int web_busy[WEB_SCREENS];      /* a frame still on its way to the page */

static void web_put(uint64_t e)
{
    unsigned h = __atomic_load_n(&web_head, __ATOMIC_RELAXED);

    if (h - __atomic_load_n(&web_tail, __ATOMIC_ACQUIRE) >= WEB_RING) {
        return;                         /* full: the main loop is stuck; drop the event */
    }
    web_ring[h % WEB_RING] = e;
    __atomic_store_n(&web_head, h + 1, __ATOMIC_RELEASE);
}

/* Called from the page (its thread): a key down (1) or up (0), as a Linux input code */
EMSCRIPTEN_KEEPALIVE void web_key(int code, int down)
{
    web_put((uint64_t)(code & 0xffff) << 1 | (down != 0));
}

/* Called from the page: the pen (or mouse) at x, y (0..32767 across screen 0), touching (1) or not (0) */
EMSCRIPTEN_KEEPALIVE void web_pointer(int x, int y, int down)
{
    x = MIN(MAX(x, 0), 32767);
    y = MIN(MAX(y, 0), 32767);
    web_put(WEB_PEN | (uint64_t)x << 32 | (uint64_t)y << 16 | (down != 0));
}

/* Called from the page once it has drawn a frame of screen i */
EMSCRIPTEN_KEEPALIVE void web_frame_done(int i)
{
    if (i >= 0 && i < WEB_SCREENS) {
        __atomic_store_n(&web_busy[i], 0, __ATOMIC_RELEASE);
    }
}

static void web_keys(void)
{
    unsigned t = web_tail, h = __atomic_load_n(&web_head, __ATOMIC_ACQUIRE);
    QemuConsole *con = qemu_console_lookup_by_index(0);

    for (; t != h; t++) {
        uint64_t e = web_ring[t % WEB_RING];

        if (e & WEB_PEN) {
            bool down = e & 1;

            qemu_input_queue_abs(con, INPUT_AXIS_X, (e >> 32) & 0x7fff, 0, 32767);
            qemu_input_queue_abs(con, INPUT_AXIS_Y, (e >> 16) & 0x7fff, 0, 32767);
            if (down != web_pen_down) {
                qemu_input_queue_btn(con, INPUT_BUTTON_LEFT, down);
                web_pen_down = down;
            }
            qemu_input_event_sync();
        } else {
            qemu_input_event_send_key_linux(con, (e >> 1) & 0xffff, e & 1);
        }
    }
    __atomic_store_n(&web_tail, t, __ATOMIC_RELEASE);
}

static void web_screens(void)
{
    for (int i = 0; i < WEB_SCREENS; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        DisplaySurface *surf;

        if (!con || !qemu_console_is_graphic(con)) {
            break;
        }
        if (__atomic_load_n(&web_busy[i], __ATOMIC_ACQUIRE)) {
            continue;                   /* the page is behind: skip this frame */
        }
        qemu_console_hw_update(con);
        surf = qemu_console_surface(con);
        if (!surf || surface_bits_per_pixel(surf) != 32) {
            continue;
        }
        web_busy[i] = 1;
        /* the page copies the pixels out before it calls web_frame_done (pointers as doubles: wasm64) */
        MAIN_THREAD_ASYNC_EM_ASM({
            /* no commas outside parentheses: EM_ASM is a macro */
            var src = HEAPU8.subarray($1, $1 + $4 * $3);
            if (Module.qembianFrame) Module.qembianFrame($0, src, $2, $3, $4);
            Module._web_frame_done($0);
        }, i, (double)(uintptr_t)surface_data(surf), surface_width(surf), surface_height(surf),
           surface_stride(surf));
    }
}

static void web_tick_cb(void *opaque)
{
    web_keys();
    web_screens();
    timer_mod(web_tick, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 1000 / WEB_FPS);
}

static void web_machine_ready(Notifier *n, void *data)
{
    web_tick = timer_new_ms(QEMU_CLOCK_REALTIME, web_tick_cb, NULL);
    timer_mod(web_tick, qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    MAIN_THREAD_ASYNC_EM_ASM({ if (Module.qembianReady) Module.qembianReady(); });
}

static Notifier web_ready = { .notify = web_machine_ready };

static void web_ui_init(void)
{
    qemu_add_machine_init_done_notifier(&web_ready);
}

type_init(web_ui_init)
