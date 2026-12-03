/*
 * syborg_gl_present.h: where the composed screen goes in a window or on a panel (present=window/kms).
 * Pure arithmetic, no GL: tests/gl_present_layout_test.py compiles it alone.
 *
 * window (Android): the largest scale that fits, aspect kept, centred, linear filtering.
 * kms = 2 (glserver --fit: a panel with the guest's aspect, the Nokia N9: 360x640 -> 480x854 on 480x864): the window
 * rule on the panel, no key strip.
 * kms = 1 (a phone's own panel, docs/hosted-eka2/pixel-3a-native-plan.md P1): the largest INTEGER scale that fits
 * (360x640 on 1080x2220 -> 3x = 1080x1920: every guest pixel a 3x3 block, sharp), centred horizontally and
 * at the TOP of the panel; the rows below stay free (the key strip). When even 1x does not fit, it falls back
 * to the window rule (a smaller panel than the guest screen).
 * Coordinates are top-down panel pixels (row 0 = top); the GL viewport is bottom-up: y_gl = ph - y - h.
 *
 * Original work for qembian. SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef SYBORG_GL_PRESENT_H
#define SYBORG_GL_PRESENT_H

typedef struct SyglPlace {
    int x, y, w, h;     /* the picture's rectangle on the panel, top-down */
    int scale;          /* integer scale (kms), 0: a fractional fit */
    int nearest;        /* 1: nearest filtering (integer scale), 0: linear */
} SyglPlace;

static inline SyglPlace sygl_place(int pw, int ph, int sw, int sh, int kms)
{
    SyglPlace p = { 0, 0, 0, 0, 0, 0 };
    if (pw <= 0 || ph <= 0 || sw <= 0 || sh <= 0) {
        return p;
    }
    if (kms == 1) {
        int k = pw / sw < ph / sh ? pw / sw : ph / sh;
        if (k >= 1) {
            p.scale = k;
            p.nearest = 1;
            p.w = sw * k;
            p.h = sh * k;
            p.x = (pw - p.w) / 2;
            p.y = 0;
            return p;
        }
    }
    double sx = (double)pw / sw, sy = (double)ph / sh, sc = sx < sy ? sx : sy;
    p.w = (int)(sw * sc);
    p.h = (int)(sh * sc);
    p.x = (pw - p.w) / 2;
    p.y = (ph - p.h) / 2;
    return p;
}

/* ---- touch: a physical panel point -> the guest's absolute pointer units (0..32767 over its screen, the
   hosted pointer ring, src/hosted/variant/hdisplay.cpp). The guest (src/standins/exyin) keeps 12 bits (units =
   value >> 3) and its default calibration maps units 0..4095 onto its LCD size (pixel = units * size / 4096)
   [inferred: linear default calibration]. So: the guest pixel under the finger first (from the picture's place,
   any scale, any guest size), then the middle of the 12-bit range that decodes to exactly that pixel. Bug
   2026-11-27 (tests/gl_touch_map_test.py): the centre of the physical spot, sent as is, decoded to the neighbour
   pixel on guests taller than 2048 rows (fewer than two units a pixel). Points outside the picture are clamped to
   its edge (a drag that leaves it slides along the edge); the return value says whether the point was inside. */
static inline int sygl_unit(int g, int size)
{
    long long lo = ((long long)g * 4096 + size - 1) / size;            /* ceil(g * 4096 / size) */
    long long hi = ((long long)(g + 1) * 4096 + size - 1) / size - 1;  /* the last unit that still decodes to g */
    long long u = (lo + hi) / 2;
    u = u < 0 ? 0 : u > 4095 ? 4095 : u;
    return (int)(u * 8 + 4);                                            /* the middle of the 3 bits the guest drops */
}

static inline int sygl_touch(SyglPlace p, int sw, int sh, int px, int py, int *ax, int *ay)
{
    if (p.w <= 0 || p.h <= 0 || sw <= 0 || sh <= 0) {
        return 0;
    }
    int in = px >= p.x && px < p.x + p.w && py >= p.y && py < p.y + p.h;
    int dx = px - p.x, dy = py - p.y;
    dx = dx < 0 ? 0 : dx >= p.w ? p.w - 1 : dx;
    dy = dy < 0 ? 0 : dy >= p.h ? p.h - 1 : dy;
    *ax = sygl_unit((int)((long long)dx * sw / p.w), sw);
    *ay = sygl_unit((int)((long long)dy * sh / p.h), sh);
    return in;
}

/* the touchscreen's axes against the panel's (host profile [touch] transform, glserver --touch-transform): swap =
   the raw X axis runs along the panel's rows (the N9's maXTouch reports 853x479 on its 480x864 portrait panel), then
   mirror in panel coordinates. A raw point -> a panel pixel. */
typedef struct SyglTouchXf { int swap, invx, invy; } SyglTouchXf;

static inline int sygl_axis(int v, int min, int max, int pixels);
static inline void sygl_touch_panel(SyglTouchXf t, int rx, int xmin, int xmax, int ry, int ymin, int ymax, int pw,
                                    int ph, int *px, int *py)
{
    int x = t.swap ? sygl_axis(ry, ymin, ymax, pw) : sygl_axis(rx, xmin, xmax, pw);
    int y = t.swap ? sygl_axis(rx, xmin, xmax, ph) : sygl_axis(ry, ymin, ymax, ph);
    *px = t.invx ? pw - 1 - x : x;
    *py = t.invy ? ph - 1 - y : y;
}

/* ---- the key strip: the panel rows below a kms picture hold the phone's front keys (the 808: Call, Menu, End),
   drawn by the server and touched like buttons. Only when at least SYGL_STRIP_MIN rows are free. */
#define SYGL_STRIP_MIN 96
#define SYGL_STRIP_KEYS 3

/* the strip's rows [*y0, *y0 + *h); 0: no strip */
static inline int sygl_strip(int pw, int ph, SyglPlace p, int *y0, int *h)
{
    int top = p.y + p.h, free_rows = ph - top;
    if (!p.scale || pw <= 0 || free_rows < SYGL_STRIP_MIN) {
        return 0;
    }
    *y0 = top;
    *h = free_rows;
    return 1;
}

/* key i's drawn rectangle (x, y, w, h; top-down): equal cells across the panel, inset by an eighth of the height */
static inline void sygl_strip_key_rect(int pw, int y0, int h, int i, int r[4])
{
    int m = h / 8, x0 = i * pw / SYGL_STRIP_KEYS, x1 = (i + 1) * pw / SYGL_STRIP_KEYS;
    r[0] = x0 + m;
    r[1] = y0 + m;
    r[2] = x1 - x0 - 2 * m;
    r[3] = h - 2 * m;
}

/* which key a panel point touches (its whole cell counts, not only the drawn part), -1: none */
static inline int sygl_strip_hit(int pw, int ph, SyglPlace p, int px, int py)
{
    int y0, h;
    if (!sygl_strip(pw, ph, p, &y0, &h) || py < y0 || py >= y0 + h || px < 0 || px >= pw) {
        return -1;
    }
    int i = (int)((long long)px * SYGL_STRIP_KEYS / pw);
    return i < SYGL_STRIP_KEYS ? i : SYGL_STRIP_KEYS - 1;
}

/* ---- idle on an OLED panel (docs/research/808-idle-screen.md): the 808's big-clock screensaver puts the display in
   partial (power-save) mode (a band of rows stays lit) and then switches the display light off. A host with an OLED
   panel keeps the panel powered at a low backlight and shows only the band (the key strip black and inert); an LCD
   host (or no partial mode) switches the panel off. Leaving partial mode or the light coming back: the full screen. */
enum { SYGL_PANEL_LIT = 0, SYGL_PANEL_IDLE = 1, SYGL_PANEL_DARK = 2 };

/* what the panel shows: light_off = the display light is off (GLCHAN_PANEL_OFF), partial = the frame buffer's
   PARTIAL_MODE word (bit 0 on), oled = the host's panel is OLED (host profile panel = "oled") */
static inline int sygl_panel_state(int light_off, unsigned partial, int oled)
{
    if (!light_off) {
        return SYGL_PANEL_LIT;
    }
    return oled && (partial & 1) ? SYGL_PANEL_IDLE : SYGL_PANEL_DARK;
}

/* the partial band on the panel (r = x, y, w, h top-down; the picture's place p, guest size sw x sh): mode bit 2 = a
   range of picture rows start..end (inclusive), else of columns. 0: no band (partial mode off, outside the picture) */
static inline int sygl_band_rect(SyglPlace p, int sw, int sh, unsigned mode, unsigned start, unsigned end, int r[4])
{
    int rows = (mode & 4) != 0, n = rows ? sh : sw;
    if (!(mode & 1) || p.w <= 0 || p.h <= 0 || sw <= 0 || sh <= 0 || start > end || start >= (unsigned)n) {
        return 0;
    }
    if (end >= (unsigned)n) {
        end = n - 1;
    }
    if (rows) {
        int y0 = p.y + (int)((long long)start * p.h / sh), y1 = p.y + (int)((long long)(end + 1) * p.h / sh);
        r[0] = p.x; r[1] = y0; r[2] = p.w; r[3] = y1 - y0;
    } else {
        int x0 = p.x + (int)((long long)start * p.w / sw), x1 = p.x + (int)((long long)(end + 1) * p.w / sw);
        r[0] = x0; r[1] = p.y; r[2] = x1 - x0; r[3] = p.h;
    }
    return 1;
}

/* the black rectangles around a band on a pw x ph panel (everything but the band, the key strip included): up to 4
   rectangles {x, y, w, h} into out, returns how many (no band: the whole panel, 1) */
static inline int sygl_band_mask(int pw, int ph, int have, const int b[4], int out[4][4])
{
    int n = 0;
    if (!have || b[2] <= 0 || b[3] <= 0) {
        out[0][0] = 0; out[0][1] = 0; out[0][2] = pw; out[0][3] = ph;
        return 1;
    }
    int bx1 = b[0] + b[2], by1 = b[1] + b[3];
    if (b[1] > 0) { out[n][0] = 0; out[n][1] = 0; out[n][2] = pw; out[n][3] = b[1]; n++; }
    if (by1 < ph) { out[n][0] = 0; out[n][1] = by1; out[n][2] = pw; out[n][3] = ph - by1; n++; }
    if (b[0] > 0) { out[n][0] = 0; out[n][1] = b[1]; out[n][2] = b[0]; out[n][3] = b[3]; n++; }
    if (bx1 < pw) { out[n][0] = bx1; out[n][1] = b[1]; out[n][2] = pw - bx1; out[n][3] = b[3]; n++; }
    return n;
}

/* a raw evdev axis value -> a panel pixel (the digitiser's range may differ from the panel's) */
static inline int sygl_axis(int v, int min, int max, int pixels)
{
    if (max <= min || pixels <= 0) {
        return 0;
    }
    long long t = (long long)(v - min) * pixels / ((long long)max - min + 1);
    return t < 0 ? 0 : t >= pixels ? pixels - 1 : (int)t;
}

#endif
